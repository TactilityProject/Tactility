#include <app/event.h>
#include <app/manager.h>
#include <app/manifest.h>
#include <app/scheduler.h>

#include <lvgl_window_manager/window_manager.h>

#include <tactility/check.h>

#include <memory>

// Included last, as it makes std:: resolve to tt::std
#include <Tactility/app/files/View.h>
#include <Tactility/app/files/State.h>

namespace tt::app::files {

extern const ::AppManifest manifest;

namespace {

int32_t appMain(int argc, char* argv[]) {
    uint32_t appInstanceId = app_scheduler_current_app_id();
    auto state = ::std::make_shared<State>();

    TaskEventGroup event_group {};
    task_event_group_construct(&event_group);

    // The view releases its event group bit when it is destroyed, so it ends before the event group does
    {
        View view(state, &event_group);
        view.loadIcons();

        AppEventSubscription sub {};
        check(app_event_subscribe(&sub, &event_group) == ERROR_NONE);

        WindowId window = 0;
        // Without a window the app has no way to close, so it ends
        bool shouldClose = window_manager_open(appInstanceId, &event_group, &window, nullptr) != ERROR_NONE;

        // File operations that were started are finished first
        while (!shouldClose || view.isBusy()) {
            uint32_t flags = 0;
            task_event_group_wait_any(&event_group, &flags, portMAX_DELAY);

            view.onEvents(flags);

            AppEvent event {};
            while (app_event_poll(&sub, &event) == ERROR_NONE) {
                switch (event.type) {
                    case APP_EVENT_CLOSE:
                        shouldClose = true;
                        view.setClosing();
                        break;
                    case APP_EVENT_RESULT:
                        // An app that was started from here has ended
                        app_manager_stop(event.result.launch_id);
                        break;
                    default:
                        break;
                }
                if (shouldClose) break;
            }

            WindowContent content {};
            const bool isShown = window_manager_begin(window, &content);
            if (isShown && content.is_new) {
                view.init(appInstanceId, content.root);
            }
            view.onMenuResult(isShown);
            if (isShown) {
                window_manager_end(window);
            }
            view.startJobs();
        }

        window_manager_close(window);
        check(app_event_unsubscribe(&sub) == ERROR_NONE);
    }

    task_event_group_destruct(&event_group);

    return 0;
}

} // namespace

extern const ::AppManifest manifest = {
    .id = "tactility.files",
    .name = "Files",
    .category = APP_CATEGORY_SYSTEM,
    .location = { APP_LOCATION_MEMORY, reinterpret_cast<void*>(appMain) },
    .flags = 0,
    .stack = {},
    .menu_category = APP_MENU_CATEGORY_TOOLS
};

} // namespace
