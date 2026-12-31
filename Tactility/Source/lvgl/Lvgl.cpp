#include <Tactility/app/launcher/Launcher.h>
#include <Tactility/app/launcher/LauncherMode.h>
#include <Tactility/lvgl/Lvgl.h>

#include <algorithm>

#ifdef ESP_PLATFORM
#include <sdkconfig.h>
#endif

#include <Tactility/CpuAffinity.h>
#include <generated_assets.h>
#include <Tactility/TactilityConfig.h>
#include <Tactility/lvgl/StartMenu.h>
#include <Tactility/lvgl/SystemMenu.h>
#include <Tactility/lvgl/TrackballInit.h>
#include <Tactility/lvgl/WindowList.h>
#include <Tactility/service/ServiceManifest.h>
#include <Tactility/service/ServiceRegistration.h>
#include <Tactility/settings/DisplaySettings.h>
#include <Tactility/settings/KeyboardSettings.h>
#include <Tactility/settings/LauncherSettings.h>
#include <Tactility/settings/Time.h>

#ifdef CONFIG_TT_TOUCH_CALIBRATION_SUPPORTED
#include <Tactility/settings/TouchCalibrationSettings.h>
#endif

#include <app/event.h>

#include <lvgl/devices/keyboard.h>
#include <lvgl/ui_assets.h>
#include <lvgl/fonts.h>
#include <lvgl/svg.h>
#include <lvgl/theme.h>
#include <lvgl/devices/pointer.h>
#include <lvgl/widgets/statusbar.h>
#include <lvgl/lvgl.h>
#include <lvgl/module.h>
#include <lvgl/widgets/toolbar.h>

#include <lvgl_window_manager/module.h>
#include <lvgl_window_manager/system_bars.h>
#include <lvgl_window_manager/window_manager.h>

#include <tactility/check.h>
#include <tactility/concurrent/thread.h>
#include <tactility/device.h>
#include <tactility/drivers/imu.h>
#include <tactility/log.h>
#include <tactility/memory.h>
#include <tactility/module.h>

namespace tt {

namespace service {
    namespace autorotate { extern const ServiceManifest manifest; }
    namespace memorychecker { extern const ServiceManifest manifest; }
    namespace statusbar { extern const ServiceManifest manifest; }
#ifdef ESP_PLATFORM
    namespace keyboardidle { extern const ServiceManifest manifest; }
#endif
}

namespace lvgl {

constexpr auto* TAG = "Lvgl";

static void stopAppFromToolbar(lv_event_t*) {
    // The action of toolbars from lvgl_toolbar_create(), which don't know their app
    AppInstanceId topmost = 0;
    if (window_manager_get_topmost_app(&topmost) == ERROR_NONE) {
        app_event_emit_close(topmost);
    }
}

// The on-screen keyboard widget itself, constructed when the root layout is created
static LvglSoftwareKeyboard softwareKeyboard { .object = nullptr };

static void onScreenCreated(lv_obj_t* root) {
    // Parented to root (not the app container) so it overlays on top of
    // everything, including the statusbar, regardless of which app is showing. Hidden until a
    // focused textarea shows it (see lvgl_keyboard_add_textarea()/textarea_show_keyboard()).
    lvgl_software_keyboard_construct(&softwareKeyboard, root);
    windowListCreate();
}

// Guarded by the LVGL lock. The callbacks below run while LVGL is locked, where files must not be read.
static settings::launcher::LauncherSettings systemBarsSettings;

static SystemBarsLayout resolveSystemBarsLayout(int32_t width, int32_t height) {
    const auto layout = settings::launcher::resolveSystemBarsLayout(systemBarsSettings, settings::launcher::getSystemBarsCapabilities(), width, height);
    return layout == settings::launcher::SystemBarsLayout::Side ? SYSTEM_BARS_LAYOUT_SIDE : SYSTEM_BARS_LAYOUT_SPLIT;
}

static SystemBarsAlignment resolveSystemBarsAlignment() {
    return systemBarsSettings.alignment == settings::launcher::SystemBarsAlignment::Right ? SYSTEM_BARS_ALIGNMENT_RIGHT : SYSTEM_BARS_ALIGNMENT_LEFT;
}

#ifdef CONFIG_TT_TOUCH_CALIBRATION_SUPPORTED

// Applies the calibration persisted by the touch calibration app to the live pointer indev.
// lvgl_devices_attach() runs before onLvglStarted(), so the default indev already exists here.
static void applySavedTouchCalibration() {
    settings::touch::TouchCalibrationSettings settings = settings::touch::loadOrGetDefault();
    if (!settings.enabled || !settings::touch::isValid(settings)) {
        return;
    }

    LvglPointerCalibration calibration = {
        .x_min = settings.xMin,
        .x_max = settings.xMax,
        .y_min = settings.yMin,
        .y_max = settings.yMax,
    };

    lvgl_lock();
    auto* indev = lvgl_pointer_get_default();
    if (indev != nullptr) {
        lvgl_pointer_set_calibration(indev, &calibration);
    }
    lvgl_unlock();
}

#endif // CONFIG_TT_TOUCH_CALIBRATION_SUPPORTED

/** Set while the UI is on a display. LVGL also runs without one, and starts the UI again when a display starts. */
static bool uiStarted = false;
#ifdef ESP_PLATFORM
// Whether the board has a keyboard backlight device that actually started. The keyboardidle service
// applies the backlight settings, so it is only added when there is a ready backlight to control;
// boards that merely declare one disabled (T-Lora Pager, T-Deck Pro, T-Deck Max) skip it.
static bool hasKeyboardBacklight() {
    Device* backlight = nullptr;
    if (device_get_by_name("keyboard_backlight", &backlight) != ERROR_NONE) {
        return false;
    }
    const bool ready = device_is_ready(backlight);
    device_put(backlight);
    return ready;
}
static bool keyboardIdleServiceAdded = false;
#endif // ESP_PLATFORM

struct LogoImage {
    lv_draw_buf_t* image = nullptr;
    /** It has a single colour, for monochrome displays */
    bool mono = false;
};

/** The icon of the start menu, which is made again when the UI starts */
static LogoImage logo;

// Runs on the rasterizer task
static void rasterizeLogo(void*) {
    logo.image = lvgl_svg_rasterize_variants(
        reinterpret_cast<const char*>(asset_logo_svg), asset_logo_svg_SIZE,
        reinterpret_cast<const char*>(asset_logo_mono_svg), asset_logo_mono_svg_SIZE,
        lvgl_theme_is_mono(), lvgl_get_shared_icon_default_font_height(), &logo.mono
    );
}

static void loadLogo() {
    if (logo.image != nullptr) {
        lv_draw_buf_destroy(logo.image);
        logo.image = nullptr;
    }
    app::launcher::runOnRasterizerTask(rasterizeLogo, nullptr);
}

static void onLvglStarted() {
    lvgl_lock();
    uiStarted = lv_display_get_default() != nullptr;
    lvgl_unlock();
    if (!uiStarted) {
        LOG_W(TAG, "No display");
        return;
    }

    // lv_display_create() (inside lvgl_devices_attach(), which already ran by this point) always
    // resets rotation to LV_DISPLAY_ROTATION_0. The only other code that ever applies a saved
    // orientation is the display settings app's dropdown change handler, so without this, every
    // LVGL restart (not just first boot) silently drops back to unrotated. Must run before
    // window_manager_start() below builds the window tree against the display's current size.
    const auto displaySettings = settings::display::loadOrGetDefault();
    lvgl_lock();
    lv_display_set_rotation(lv_display_get_default(), settings::display::toLvglDisplayRotation(displaySettings.orientation));
    // The theme uses LVGL's built-in default font, the generated text font replaces it for every widget that inherits it
    const lv_font_t* text_font = lvgl_get_text_font(FONT_SIZE_DEFAULT);
    lv_obj_set_style_text_font(lv_screen_active(), text_font, LV_STATE_DEFAULT);
    lv_obj_set_style_text_font(lv_layer_top(), text_font, LV_STATE_DEFAULT);
    lvgl_unlock();

    // The launcher shows the icons right away. Icons that are still current are kept.
    // At boot, the boot app loads them while it shows its logo.
    static bool started = false;
    if (started) {
        app::launcher::loadPackageIcons(nullptr);
        app::launcher::loadSettingsIcons(nullptr);
    }
    started = true;

    // The statusbar fits itself into the top of round and rounded displays
    lvgl_statusbar_set_menu_callback(systemMenuShow);
    lvgl_statusbar_set_time_format_24h(settings::isTimeFormat24Hour());
    const auto launcherSettings = settings::launcher::loadOrGetDefault();
    lvgl_lock();
    systemBarsSettings = launcherSettings;
    app::launcher::setBackground(launcherSettings.background);
    lvgl_unlock();
    loadLogo();
    const SystemBarsConfig systemBarsConfig = {
        .show_menu = systemMenuShow,
        .show_notifications = systemMenuShowNotifications,
        .show_start_menu = startMenuShow,
        .start_menu_icon = reinterpret_cast<const lv_image_dsc_t*>(logo.image),
        .start_menu_icon_recolor = logo.mono,
        .resolve_layout = resolveSystemBarsLayout,
        .resolve_alignment = resolveSystemBarsAlignment,
        .on_screen_created = onScreenCreated,
    };
    system_bars_configure(&systemBarsConfig);
    window_manager_set_open_maximized(launcherSettings.openMaximized);
    window_manager_set_mode(launcherSettings.stackedWindows ? WINDOW_MODE_STACKED : WINDOW_MODE_SINGLE);
    check(module_ensure_started(&lvgl_window_manager_module) == ERROR_NONE);

    ToolbarConfig toolbar_config = { .nav_action_callback = stopAppFromToolbar };
    lvgl_toolbar_configure(&toolbar_config);

    addService(service::statusbar::manifest);
    addService(service::memorychecker::manifest);
    if (device_exists_of_type(&IMU_TYPE)) {
        addService(service::autorotate::manifest);
    }
#ifdef ESP_PLATFORM
    if (hasKeyboardBacklight()) {
        addService(service::keyboardidle::manifest);
        keyboardIdleServiceAdded = true;
    }
#endif

    lvgl::initTrackball();

#ifdef CONFIG_TT_TOUCH_CALIBRATION_SUPPORTED
    applySavedTouchCalibration();
#endif

    // Apply the "Mobile keyboard" long-press pop-over setting to the shared software keyboard.
    // Read live at press time, so this only needs to run once at start (like the backlight settings).
    const auto keyboardSettings = settings::keyboard::loadOrGetDefault();
    lvgl_lock();
    lvgl_keyboard_set_mobile_popover_enabled(keyboardSettings.mobileKeyboardEnabled);
    lvgl_keyboard_set_mobile_popover_slide(keyboardSettings.mobileKeyboardSlide);
    lvgl_unlock();

    memory_log_stats();
}

static void onLvglStopped() {
    if (!uiStarted) {
        return;
    }
    uiStarted = false;

    if (device_exists_of_type(&IMU_TYPE)) {
        check(service::removeService(service::autorotate::manifest.id));
    }
#ifdef ESP_PLATFORM
    if (keyboardIdleServiceAdded) {
        check(service::removeService(service::keyboardidle::manifest.id));
        keyboardIdleServiceAdded = false;
    }
#endif
    check(service::removeService(service::memorychecker::manifest.id));
    check(service::removeService(service::statusbar::manifest.id));

    if (softwareKeyboard.object != nullptr) {
        // lv_obj_delete() walks/mutates the object graph (event lists, group membership,
        // parent/child links). Without the LVGL lock this can race the LVGL port task's own
        // concurrent traversal (input dispatch, timers, animations), producing an intermittent
        // double-free/use-after-free inside lv_obj_destructor/lv_event_mark_deleted.
        lvgl_lock();
        lvgl_software_keyboard_destruct(&softwareKeyboard);
        lvgl_unlock();
    }

    module_stop(&lvgl_window_manager_module);

    memory_log_stats();
}

bool isStarted() {
    return module_is_started(&lvgl_module);
}

void start() {
    static bool configured = false;
    if (!configured) {
        const LvglUiAssets uiAssets = { reinterpret_cast<const char*>(asset_cursor_svg), asset_cursor_svg_SIZE };
        lvgl_ui_assets_configure(&uiAssets);
        lvgl_module_configure((LvglModuleConfig) {
            .on_start = onLvglStarted,
            .on_stop = onLvglStopped,
            .task_priority = THREAD_PRIORITY_HIGHER,
            .task_stack_size = 10144,
#ifdef ESP_PLATFORM
            .task_affinity = getCpuAffinityConfiguration().graphics
#endif
        });
        configured = true;
    }
    check(module_ensure_started(&lvgl_module) == ERROR_NONE);
}

void applySystemBarsSettings(const settings::launcher::LauncherSettings& settings) {
    systemBarsSettings = settings;
    app::launcher::setBackground(settings.background);
    system_bars_refresh();
}

void stop() {
    module_stop(&lvgl_module);
}

} // namespace lvgl

} // namespace tt
