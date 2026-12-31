#include <app/event.h>
#include <app/location.h>
#include <app/manager.h>
#include <app/manifest.h>
#include <app/scheduler.h>
#include <app/start.h>

#include <atomic>
#include <cstring>
#include <new>
#include <string>
#include <vector>

#include <lvgl/lvgl.h>
#include <lvgl/theme.h>

#include <lvgl_window_manager/system_bars.h>
#include <lvgl_window_manager/window_manager.h>

#include <tactility/check.h>
#include <tactility/file_ops.h>
#include <tactility/log.h>
#include <tactility/memory.h>
#include <tactility/safe_mode.h>
#include <tactility/time.h>

#include <Tactility/app/TileGrid.h>
#include <Tactility/i18n/AppNames.h>
#include <Tactility/app/launcher/DesktopImage.h>
#include <Tactility/app/launcher/FirmwareUpdateResult.h>
#include <Tactility/app/launcher/Launcher.h>
#include <Tactility/app/launcher/LauncherMode.h>
#include <Tactility/app/setup/Setup.h>
#ifdef CONFIG_TT_TOUCH_CALIBRATION_REQUIRED
#include <Tactility/app/touchcalibration/TouchCalibration.h>
#include <Tactility/settings/TouchCalibrationSettings.h>
#endif
#include <Tactility/settings/BootSettings.h>
#include <Tactility/Tactility.h>

namespace tt::app::launcher {

constexpr auto* TAG = "Launcher";

namespace {

void collectItems(lv_obj_t* grid, void* userData);
void onTilesCleared(lv_obj_t* grid, void* userData);
void onAppClicked(lv_obj_t* grid, const LvglTileGridItem* item, void* userData);
void onAppLongPressed(lv_obj_t* grid, const LvglTileGridItem* item, void* userData);
void onAppKey(lv_obj_t* grid, const LvglTileGridItem* item, uint32_t key, void* userData);

enum class Mode {
    Apps,
    Settings,
};

const LauncherMode& getLauncherMode(Mode mode) {
    return mode == Mode::Settings ? SETTINGS_MODE : APPS_MODE;
}

Mode getOtherMode(Mode mode) {
    return mode == Mode::Settings ? Mode::Apps : Mode::Settings;
}

struct Context {
    uint32_t appInstanceId = 0;
    Mode mode = Mode::Apps;
    // Set while the widgets exist, accessed with the LVGL lock held
    bool widgetsExist = false;
    // Set by the package listener, handled by appMain
    TaskEventGroup* eventGroup = nullptr;
    uint32_t packagesChangedBit = 0;
    std::atomic<bool> packagesChanged { false };
    // Set when the settings are shown before their icons are loaded
    std::atomic<bool> settingsIconsRequested { false };
    /** Set while the widgets exist, accessed with the LVGL lock held */
    lv_obj_t* grid = nullptr;
    /** The page of the grid, kept while there are no widgets */
    uint32_t page = 0;
    /** The transparent content of the window in stacked mode. Set while the widget exists, accessed with the LVGL lock held. */
    lv_obj_t* desktop = nullptr;
    /** Signaled when the background or the size of the desktop changed */
    uint32_t desktopBit = 0;
    // Only used by appMain
    DesktopImageConfig desktopConfig;
    lv_image_dsc_t* desktopImage = nullptr;
};

/** The running launcher, or nullptr. Guarded by the LVGL lock. */
Context* runningContext = nullptr;
/** Guarded by the LVGL lock */
settings::launcher::Background currentBackground = settings::launcher::Background::None;

void requestOutdatedIcons(Context* ctx) {
    // The theme changed since the icons were rasterized, or the locale since the app names were read: the file operations
    // task loads them again, then the grid is rebuilt
    const bool appIconsOutdated = !areAppIconsCurrent() || !i18n::areAppNamesCurrent();
    const bool settingsIconsOutdated = areSettingsIconsLoaded() && !areSettingsIconsCurrent();
    if (appIconsOutdated || settingsIconsOutdated) {
        // Only set, never cleared: a package change from the listener can arrive at the same time
        if (appIconsOutdated) ctx->packagesChanged = true;
        if (settingsIconsOutdated) ctx->settingsIconsRequested = true;
        task_event_group_signal(ctx->eventGroup, ctx->packagesChangedBit);
    }
}

void collectItems(lv_obj_t* grid, void* userData) {
    auto* ctx = static_cast<Context*>(userData);
    requestOutdatedIcons(ctx);
    addTileGridItems(grid, getLauncherMode(ctx->mode).collect());
}

// The tiles that showed replaced icon images are gone
void onTilesCleared(lv_obj_t*, void*) {
    releaseRetiredAppIcons();
    releaseRetiredSettingsIcons();
}

// Runs on the thread that installs or removes the package
void onPackagesChanged(void* userData) {
    auto* ctx = static_cast<Context*>(userData);
    ctx->packagesChanged = true;
    task_event_group_signal(ctx->eventGroup, ctx->packagesChangedBit);
}

// Not in the context of the app: a queued start still runs after the app has closed
std::atomic<bool> isStartQueued = false;
/** When the last app started, or 0 when the launcher was shown again since then */
std::atomic<size_t> appStartMillis = 0;
// An app needs some time to show its window, and the launcher can still be tapped until then
constexpr size_t APP_WINDOW_TIMEOUT_MS = 1000;

struct StartAppJob {
    std::string appId;
};

// Starting an app can load it from a file, so it runs on the file operations task, which frees the job
void startApp(void* context) {
    auto* job = static_cast<StartAppJob*>(context);
    if (window_manager_start_app(job->appId.c_str()) == ERROR_NONE) {
        appStartMillis = get_millis();
    }
    delete job;
    isStartQueued = false;
}

void queueStartApp(const char* appId) {
    const size_t startMillis = appStartMillis;
    if (isStartQueued || (startMillis != 0 && get_millis() - startMillis < APP_WINDOW_TIMEOUT_MS)) {
        return;
    }
    isStartQueued = true;
    auto* job = new (::std::nothrow) StartAppJob { appId };
    if (job == nullptr || file_ops_queue(startApp, job, nullptr) != ERROR_NONE) {
        LOG_E(TAG, "Failed to queue starting %s", appId);
        delete job;
        isStartQueued = false;
    }
}

void onAppClicked(lv_obj_t*, const LvglTileGridItem* item, void*) {
    queueStartApp(item->id);
}

void requestRepopulate(void* context, bool keepSelection) {
    auto* ctx = static_cast<Context*>(context);
    lvgl_lock();
    if (ctx->widgetsExist) {
        lvgl_tile_grid_request_repopulate(ctx->grid, keepSelection);
    }
    lvgl_unlock();
}

void onAppLongPressed(lv_obj_t*, const LvglTileGridItem* item, void* userData) {
    auto* ctx = static_cast<Context*>(userData);
    const LauncherMode& mode = getLauncherMode(ctx->mode);
    if (mode.onLongPressed != nullptr) {
        mode.onLongPressed({ ctx->appInstanceId, requestRepopulate, ctx }, *item);
    }
}

void onAppKey(lv_obj_t* grid, const LvglTileGridItem* item, uint32_t key, void* userData) {
    auto* ctx = static_cast<Context*>(userData);
    const LauncherMode& mode = getLauncherMode(ctx->mode);
    if (mode.onKey != nullptr) {
        mode.onKey({ ctx->appInstanceId, requestRepopulate, ctx }, grid, *item, key);
    }
}

// The monochrome theme's primary color is black, also on a black background
LvglTileGridIconColor getIconColor(const LauncherMode& mode) {
    return lvgl_theme_is_mono() ? LVGL_TILE_GRID_ICON_COLOR_DEFAULT : mode.iconColor;
}

void applyMode(Context* ctx) {
    const auto& mode = getLauncherMode(ctx->mode);
    lvgl_tile_grid_set_style(ctx->grid, mode.tileStyle);
    lvgl_tile_grid_set_icon_color(ctx->grid, getIconColor(mode));
}

void onModeButtonPressed(void* userData) {
    auto* ctx = static_cast<Context*>(userData);
    ctx->mode = getOtherMode(ctx->mode);
    if (ctx->mode == Mode::Settings && !areSettingsIconsCurrent()) {
        ctx->settingsIconsRequested = true;
        task_event_group_signal(ctx->eventGroup, ctx->packagesChangedBit);
    }
    applyMode(ctx);
    lvgl_tile_grid_show_first_page(ctx->grid);
    ctx->page = 0;
    lvgl_tile_grid_request_repopulate(ctx->grid, false);
    system_bars_set_main_action(getLauncherMode(getOtherMode(ctx->mode)).buttonIcon, onModeButtonPressed, ctx);
}

// Other tasks use the grid with the LVGL lock held, so they must know that it is gone
void onGridDeleted(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    ctx->widgetsExist = false;
    ctx->page = lvgl_tile_grid_get_page(ctx->grid);
    ctx->grid = nullptr;
}

void onDesktopEvent(lv_event_t* event) {
    auto* ctx = static_cast<Context*>(lv_event_get_user_data(event));
    if (lv_event_get_code(event) == LV_EVENT_DELETE) {
        ctx->desktop = nullptr;
    } else {
        task_event_group_signal(ctx->eventGroup, ctx->desktopBit);
    }
}

void createDesktop(lv_obj_t* parent, Context* ctx) {
    ctx->desktop = parent;
    lv_obj_set_style_bg_opa(parent, LV_OPA_TRANSP, LV_STATE_DEFAULT);
    system_bars_set_background(ctx->desktopImage);
    lv_obj_add_event_cb(ctx->desktop, onDesktopEvent, LV_EVENT_SIZE_CHANGED, ctx);
    lv_obj_add_event_cb(ctx->desktop, onDesktopEvent, LV_EVENT_DELETE, ctx);
}

/** Draws the background again when what it depends on changed. Call without the LVGL lock, as drawing takes long. */
void updateDesktop(Context* ctx) {
    DesktopImageConfig config;
    lvgl_lock();
    if (ctx->desktop != nullptr && !lvgl_theme_is_mono()) {
        LvglThemeSettings theme;
        lvgl_theme_get_settings(&theme);
        config.background = currentBackground;
        config.primaryColor = lv_color_to_u32(theme.color_primary) & 0xFFFFFF;
        config.width = lv_display_get_horizontal_resolution(lv_obj_get_display(ctx->desktop));
        config.height = lv_display_get_vertical_resolution(lv_obj_get_display(ctx->desktop));
    }
    lvgl_unlock();

    if (config == ctx->desktopConfig) {
        return;
    }

    lv_image_dsc_t* image = createDesktopImage(config);
    if (image == nullptr && config.background != settings::launcher::Background::None) {
        // The current image stays, and the next change tries again
        return;
    }
    lv_image_dsc_t* previous = ctx->desktopImage;
    ctx->desktopImage = image;
    ctx->desktopConfig = config;
    lvgl_lock();
    system_bars_set_background(ctx->desktopImage);
    lvgl_unlock();
    deleteDesktopImage(previous);
}

void createWidgets(lv_obj_t* parent, Context* ctx) {
    if (window_manager_get_mode() == WINDOW_MODE_STACKED) {
        // The start menu has the apps, so this is the desktop behind the windows
        createDesktop(parent, ctx);
        return;
    }
    lv_obj_set_flex_flow(parent, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(parent, 0, LV_STATE_DEFAULT);

    const auto& mode = getLauncherMode(ctx->mode);
    const LvglTileGridConfig config = {
        .style = mode.tileStyle,
        .icon_color = getIconColor(mode),
        .swipe_navigation = true,
        .callbacks = {
            .collect = collectItems,
            .on_clicked = onAppClicked,
            .on_long_pressed = onAppLongPressed,
            .on_key = onAppKey,
            .resolve_image = nullptr,
            .resolve_icon = nullptr,
            .on_page_changed = nullptr,
            .on_tiles_cleared = onTilesCleared,
            .user_data = ctx,
        },
        .paging = getSystemBarsPaging(),
        .page = ctx->page,
    };
    ctx->grid = lvgl_tile_grid_create(parent, &config);
    if (ctx->grid == nullptr) {
        LOG_E(TAG, "Failed to create the grid");
        return;
    }
    lv_obj_add_event_cb(parent, onGridDeleted, LV_EVENT_DELETE, ctx);
    system_bars_set_main_action(getLauncherMode(getOtherMode(ctx->mode)).buttonIcon, onModeButtonPressed, ctx);
    ctx->widgetsExist = true;
    appStartMillis = 0;
}

#ifdef CONFIG_TT_TOUCH_CALIBRATION_REQUIRED
// Reads the settings file, so it runs on the file operations task
bool isTouchCalibrated() {
    settings::touch::TouchCalibrationSettings calibration;
    return settings::touch::load(calibration) && calibration.enabled && settings::touch::isValid(calibration);
}
#endif

struct AutoStartJob {
    uint32_t launcherInstanceId;
    // The touch calibration finished since the launcher started
    bool touchCalibrated;
};

// Reads settings files, so it runs on the file operations task, which frees the job.
// The job is not in the context of the app: queued work still runs after the app has closed.
void runAutoStart(void* context) {
    [[maybe_unused]] const auto job = *static_cast<AutoStartJob*>(context);
    delete static_cast<AutoStartJob*>(context);

    enum class Target { None, App, Setup };
    Target target = Target::None;
    settings::BootSettings boot_properties;
    AppStartContext context_to_start;
    if (safe_mode_is_active()) {
        LOG_I(TAG, "Safe mode: no auto-start");
        if (!setup::isCompleted()) {
            target = Target::Setup;
        }
    } else if (
        // Auto-start due to built-in requirement
        strcmp(CONFIG_TT_AUTO_START_APP_ID, "") != 0 &&
        app_start_context_from_id(CONFIG_TT_AUTO_START_APP_ID, &context_to_start) == ERROR_NONE
    ) {
        LOG_I(TAG, "Starting %s", CONFIG_TT_AUTO_START_APP_ID);
        target = Target::App;
    } else if (
        // Auto-start due to user configuration
        settings::loadBootSettings(boot_properties) &&
        !boot_properties.autoStartAppId.empty() &&
        app_start_context_from_id(boot_properties.autoStartAppId.c_str(), &context_to_start) == ERROR_NONE
    ) {
        LOG_I(TAG, "Starting %s", boot_properties.autoStartAppId.c_str());
        target = Target::App;
    } else if (!setup::isCompleted()) {
        // No auto-start, consider running system setup
        target = Target::Setup;
    }

#ifdef CONFIG_TT_TOUCH_CALIBRATION_REQUIRED
    // The device isn't usable without a calibration, so it runs first. The setup always starts with it, also when
    // one was saved, so that a calibration that doesn't work can be redone by restarting before the setup is finished.
    // The launcher runs this again when the calibration ended.
    if (!job.touchCalibrated && (target == Target::Setup || !isTouchCalibrated())) {
        LOG_I(TAG, "Starting touch calibration");
        touchcalibration::start(job.launcherInstanceId);
        return;
    }
#endif

    if (target == Target::App) {
        uint32_t app_launch_id;
        app_start_with_context(&context_to_start, &app_launch_id);
    } else if (target == Target::Setup) {
        setup::start();
    }
}

// Queues the auto start, which needs the launcher's instance id to receive the result of a calibration
void queueAutoStart(uint32_t launcherInstanceId, bool touchCalibrated) {
    auto* job = new (::std::nothrow) AutoStartJob { launcherInstanceId, touchCalibrated };
    if (job == nullptr || file_ops_queue(runAutoStart, job, nullptr) != ERROR_NONE) {
        LOG_E(TAG, "Failed to queue the auto start");
        delete job;
    }
}

// What a queued icon job loads
struct IconJob {
    bool packages;
    bool settings;
};

// Reads the icon files, so it runs on the file operations task, which frees the job.
// The job is not in the context of the app: queued work still runs after the app has closed.
void loadIcons(void* context) {
    auto* job = static_cast<IconJob*>(context);
    if (job->packages) loadPackageIcons(nullptr);
    if (job->settings) loadSettingsIcons(nullptr);
    delete job;
}

// Reads files, so it runs on the file operations task
void loadLauncherData(void*) {
    loadFavourites(nullptr);
    loadPackageIcons(nullptr);
}

int32_t appMain(int argc, char* argv[]) {
    uint32_t appInstanceId = app_scheduler_current_app_id();

    TaskEventGroup event_group {};
    task_event_group_construct(&event_group);

    AppEventSubscription sub {};
    check(app_event_subscribe(&sub, &event_group) == ERROR_NONE);

    FileOpsSubscription file_ops_sub {};
    file_ops_tag(&file_ops_sub, "Launcher");
    check(file_ops_subscribe(&file_ops_sub, &event_group) == ERROR_NONE);

    Context ctx;
    ctx.appInstanceId = appInstanceId;
    ctx.eventGroup = &event_group;
    check(task_event_group_claim_bit(&event_group, &ctx.packagesChangedBit) == ERROR_NONE);
    check(app_manager_add_package_listener(onPackagesChanged, &ctx) == ERROR_NONE);
    check(task_event_group_claim_bit(&event_group, &ctx.desktopBit) == ERROR_NONE);
    uint32_t bootCompletedBit = 0;
    check(task_event_group_claim_bit(&event_group, &bootCompletedBit) == ERROR_NONE);
    setBootCompletedListener(&event_group, bootCompletedBit);

    lvgl_lock();
    runningContext = &ctx;
    lvgl_unlock();

    WindowId window = 0;
    bool windowCreated = false;
    bool iconsReloading = false;
    bool updateResultShown = false;
#ifdef CONFIG_TT_TOUCH_CALIBRATION_REQUIRED
    bool touchCalibrationFinished = false;
#endif

    // The window is created once the favourites are loaded, so its first render has the final order
    check(file_ops_queue(loadLauncherData, nullptr, &file_ops_sub) == ERROR_NONE);

    // The launcher is meant to stay resident (it's the home screen) - it only gives up its
    // thread when app-module's scheduler asks it to (e.g. another new-model app is started).
    while (true) {
        task_event_group_wait_any(&event_group, nullptr, portMAX_DELAY);

        if (!windowCreated && file_ops_poll(&file_ops_sub) == ERROR_NONE) {
            if (window_manager_open(appInstanceId, &event_group, &window, nullptr) != ERROR_NONE) {
                LOG_E(TAG, "Failed to open the window");
            }
            windowCreated = true;
            // The file operations run in order: the favourites are available when auto-start runs
            queueAutoStart(appInstanceId, false);
        }

        // On top of the window, so it's not buried by it
        if (windowCreated && !updateResultShown && isBootCompleted()) {
            updateResultShown = true;
            showFirmwareUpdateResult(appInstanceId);
        }

        if (windowCreated && iconsReloading && file_ops_poll(&file_ops_sub) == ERROR_NONE) {
            iconsReloading = false;
            // A buried window has no widgets: it collects the items again when it surfaces
            // Replaced images are freed by the rebuild, or right away when there are no tiles
            lvgl_lock();
            if (ctx.widgetsExist) {
                lvgl_tile_grid_request_repopulate(ctx.grid, true);
            } else {
                releaseRetiredAppIcons();
                releaseRetiredSettingsIcons();
            }
            lvgl_unlock();
        }
        if (windowCreated && !iconsReloading) {
            const bool packages = ctx.packagesChanged.exchange(false);
            const bool settings = ctx.settingsIconsRequested.exchange(false);
            if (packages || settings) {
                auto* job = new (::std::nothrow) IconJob { packages, settings };
                if (job != nullptr && file_ops_queue(loadIcons, job, &file_ops_sub) == ERROR_NONE) {
                    iconsReloading = true;
                } else {
                    LOG_E(TAG, "Failed to queue loading the icons");
                    delete job;
                    // Tried again when the next request arrives
                    if (packages) ctx.packagesChanged = true;
                    if (settings) ctx.settingsIconsRequested = true;
                }
            }
        }

        bool shouldClose = false;
        AppEvent event {};
        while (app_event_poll(&sub, &event) == ERROR_NONE) {
            if (event.type == APP_EVENT_CLOSE) {
                shouldClose = true;
                break;
            }
#ifdef CONFIG_TT_TOUCH_CALIBRATION_REQUIRED
            // The launcher only starts a child for the touch calibration. The auto start runs again to check the result
            if (event.type == APP_EVENT_RESULT) {
                app_manager_stop(event.result.launch_id);
                // A cancelled or failed calibration starts again. The result is 0 when it was applied
                touchCalibrationFinished = touchCalibrationFinished || event.result.result == 0;
                queueAutoStart(appInstanceId, touchCalibrationFinished);
            }
#endif
        }
        if (shouldClose) break;

        WindowContent content {};
        if (windowCreated && window_manager_begin(window, &content)) {
            if (content.is_new) {
                createWidgets(content.root, &ctx);
            }
            window_manager_end(window);
        }
        if (windowCreated) {
            updateDesktop(&ctx);
        }
    }

    lvgl_lock();
    runningContext = nullptr;
    lvgl_unlock();
    if (windowCreated) {
        window_manager_close(window);
    }
    lvgl_lock();
    system_bars_set_background(nullptr);
    lvgl_unlock();
    deleteDesktopImage(ctx.desktopImage);
    // No tile shows an icon image anymore
    releaseRetiredAppIcons();
    releaseRetiredSettingsIcons();
    app_manager_remove_package_listener(onPackagesChanged, &ctx);
    setBootCompletedListener(nullptr, 0);
    task_event_group_release_bit(&event_group, bootCompletedBit);
    task_event_group_release_bit(&event_group, ctx.desktopBit);
    task_event_group_release_bit(&event_group, ctx.packagesChangedBit);
    file_ops_unsubscribe(&file_ops_sub);
    check(app_event_unsubscribe(&sub) == ERROR_NONE);
    task_event_group_destruct(&event_group);
    return 0;
}

} // namespace

void startAppFromMenu(const char* appId) {
    queueStartApp(appId);
}

void showAppActions(const char* appId, const char* name) {
    if (runningContext != nullptr) {
        LvglTileGridItem item {};
        item.id = appId;
        item.name = name;
        APPS_MODE.onLongPressed({ runningContext->appInstanceId, requestRepopulate, runningContext }, item);
    }
}

void refreshAppIcons() {
    if (runningContext != nullptr) {
        requestOutdatedIcons(runningContext);
    }
}

void setBackground(settings::launcher::Background background) {
    currentBackground = background;
    if (runningContext != nullptr) {
        task_event_group_signal(runningContext->eventGroup, runningContext->desktopBit);
    }
}

extern const ::AppManifest manifest = {
    .id = "tactility.launcher",
    .name = "Launcher",
    .category = APP_CATEGORY_SYSTEM,
    .location = { .type = APP_LOCATION_MEMORY, .location = reinterpret_cast<void*>(appMain) },
    .flags = APP_MANIFEST_FLAG_HIDDEN,
    // All file operations run on the file operations task, so the stack can be in external RAM
    .stack = { .depth = 4096, .desired_memory_capability = MEMORY_CAPABILITY_EXTERNAL },
};

} // namespace
