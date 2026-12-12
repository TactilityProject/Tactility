#include <Tactility/app/boot/BootInit.h>

#include <algorithm>
#include <sys/stat.h>

#include "Tactility/network/NtpPrivate.h"
#include "Tactility/settings/LastKnownTime.h"
#include "Tactility/settings/TimePrivate.h"

#include <tactility/check.h>
#include <tactility/delay.h>
#include <tactility/drivers/backlight.h>
#include <tactility/drivers/display.h>
#include <tactility/paths.h>
#include <tactility/drivers/power_supply.h>
#include <tactility/drivers/vibration.h>
#include <tactility/safe_mode.h>
#include <tactility/log.h>
#include <tactility/memory.h>
#include <tactility/system_event.h>
#include <tactility/time.h>
#include <tactility/Memory.hpp>

#include <lvgl.h>
#include <lvgl/lvgl.h>
#include <lvgl_window_manager/system_bars.h>
#include <lvgl_window_manager/window_manager.h>

#include <app/manager.h>
#include <app/scheduler.h>
#include <localisation/tr.h>
#include <notification/notification.h>
#include <app/manifest.h>
#include <app/start.h>

#include <Tactility/PanicHandler.h>
#include <Tactility/TactilityPrivate.h>
#include <Tactility/i18n/Localisation.h>
#include <Tactility/app/boot/BootScreen.h>
#include <Tactility/app/boot/BootScripts.h>
#include <Tactility/app/launcher/FirmwareUpdateResult.h>
#include <Tactility/app/launcher/LauncherMode.h>
#include <Tactility/file/File.h>
#include <generated_assets.h>
#include <Tactility/hal/usb/Usb.h>
#include <Tactility/hal/usb/UsbHost.h>
#include <Tactility/lvgl/Fonts.h>
#include <Tactility/lvgl/Lvgl.h>
#include <Tactility/lvgl/Theme.h>
#include <Tactility/settings/AppearanceSettings.h>
#include <Tactility/settings/BootSettings.h>
#include <Tactility/settings/DisplaySettings.h>
#include <Tactility/settings/GrovePortSettings.h>
#include <Tactility/settings/VibrationSettings.h>


#ifdef ESP_PLATFORM
#include <Tactility/app/crashdiagnostics/CrashDiagnostics.h>
#include <esp_system.h>
#include <sdkconfig.h>
#else
#define CONFIG_TT_SPLASH_DURATION 0
#endif

namespace tt::app::boot {

constexpr auto* TAG = "Boot";
constexpr auto* DEFAULT_LAUNCHER_ID = "tactility.launcher";
constexpr auto* BOOT_APP_ID = "tactility.boot";

namespace {

/** The logo of the boot screen, which is shown again with LVGL while the data of the launcher loads */
struct LvglLogo {
    /** The data of a custom logo, empty for a built-in one */
    std::unique_ptr<uint8_t[]> customData;
    BootLogo logo;
    lv_image_dsc_t image {};
    WindowId window = 0;
};

LvglLogo& lvglLogo() {
    static LvglLogo* instance = tt::newObject<LvglLogo>();
    check(instance != nullptr);
    return *instance;
}

bool getPngSize(const BootLogo& logo, uint32_t& width, uint32_t& height);

/** Like the boot screen: the logo at its own size, centered on a black background */
void createLogoWidgets(lv_obj_t* parent, void*) {
    system_bars_set_statusbar_visible(false);
    lv_obj_set_style_bg_color(parent, lv_color_black(), LV_STATE_DEFAULT);
    lv_obj_set_style_bg_opa(parent, LV_OPA_COVER, LV_STATE_DEFAULT);
    auto& state = lvglLogo();
    if (state.logo.data == nullptr) {
        return;
    }
    state.image.header.magic = LV_IMAGE_HEADER_MAGIC;
    state.image.header.cf = LV_COLOR_FORMAT_RAW;
    state.image.data = state.logo.data;
    state.image.data_size = static_cast<uint32_t>(state.logo.size);
    auto* image = lv_image_create(parent);
    lv_image_set_src(image, &state.image);
    uint32_t width = 0;
    uint32_t height = 0;
    if (!getPngSize(state.logo, width, height)) {
        lv_obj_center(image);
        return;
    }
    // At the screen position of BootScreen::draw(), which centers the logo by rounding down. Relative to the
    // content of the window, which needn't start at the top left of the screen.
    lv_display_t* display = lv_obj_get_display(parent);
    const auto screen_width = lv_display_get_horizontal_resolution(display);
    const auto screen_height = lv_display_get_vertical_resolution(display);
    const int left = static_cast<int>((screen_width - static_cast<int>(width)) * 0.5f);
    const int top = static_cast<int>((screen_height - static_cast<int>(height)) * 0.5f);
    lv_obj_update_layout(parent);
    lv_area_t content;
    lv_obj_get_content_coords(parent, &content);
    lv_obj_set_ignore_layout(image, true);
    lv_obj_set_pos(image, left - content.x1, top - content.y1);
    // A logo that is larger than the window must not make it scroll
    lv_obj_set_scrollable(parent, false);
}

void destroyLogoWidgets(void*) {
    system_bars_set_statusbar_visible(true);
}

/**
 * Rasterizes the icons of the launcher, so it shows them right away. Runs on the boot task, as rasterizing needs more
 * stack than the file operations task has.
 */
void loadLauncherIcons() {
    launcher::loadPackageIcons(nullptr);
    launcher::loadSettingsIcons(nullptr);
}

/** Reads the size from the IHDR chunk of a PNG image */
bool getPngSize(const BootLogo& logo, uint32_t& width, uint32_t& height) {
    if (logo.size < 24) {
        return false;
    }
    const auto read_u32 = [&logo](size_t offset) {
        return (static_cast<uint32_t>(logo.data[offset]) << 24) | (static_cast<uint32_t>(logo.data[offset + 1]) << 16) |
            (static_cast<uint32_t>(logo.data[offset + 2]) << 8) | static_cast<uint32_t>(logo.data[offset + 3]);
    };
    width = read_u32(16);
    height = read_u32(20);
    return true;
}

/**
 * Picks the largest logo that takes at most 60% of the width and of the height of the screen,
 * and at most an eighth of its surface. Without such a logo, the smallest one is used.
 * @param[in] logos sorted from small to large
 */
BootLogo getSizedLogo(const BootScreen& screen, std::initializer_list<BootLogo> logos) {
    const uint64_t screen_width = screen.getLogicalWidth();
    const uint64_t screen_height = screen.getLogicalHeight();
    BootLogo selected = *logos.begin();
    for (const auto& logo : logos) {
        uint32_t width = 0;
        uint32_t height = 0;
        if (getPngSize(logo, width, height) &&
            width * 10 <= screen_width * 6 &&
            height * 10 <= screen_height * 6 &&
            static_cast<uint64_t>(width) * height * 8 <= screen_width * screen_height) {
            selected = logo;
        }
    }
    return selected;
}

BootLogo getLogo(const BootScreen& screen) {
    return getSizedLogo(screen, {
        { asset_boot_logo_small_png, asset_boot_logo_small_png_SIZE },
        { asset_boot_logo_medium_png, asset_boot_logo_medium_png_SIZE },
        { asset_boot_logo_large_png, asset_boot_logo_large_png_SIZE }
    });
}

/** Larger images would take long to decode, and to load at boot */
constexpr size_t MAX_CUSTOM_LOGO_SIZE = 512 * 1024;

/**
 * Reads the custom logo from boot.png in the data path.
 * @param[out] data holds the PNG data of the returned logo
 * @return the custom logo, or an empty one when there is none
 */
BootLogo loadCustomLogo(std::unique_ptr<uint8_t[]>& data) {
    char path[128];
    if (paths_get_data_path(path, sizeof(path)) != ERROR_NONE) {
        return {};
    }
    const auto file_path = std::string(path) + "/boot.png";
    struct stat file_stat {};
    if (stat(file_path.c_str(), &file_stat) != 0) {
        return {};
    }
    // The read aborts when there isn't enough memory, so files that don't fit are skipped
    const auto file_size = static_cast<size_t>(file_stat.st_size);
    const size_t largest_block = std::max(memory_heap_largest_block(), memory_external_largest_block());
    if (file_size > MAX_CUSTOM_LOGO_SIZE || (largest_block != 0 && file_size > largest_block)) {
        LOG_W(TAG, "Skipped %s, which is too large (%u bytes)", file_path.c_str(), static_cast<unsigned>(file_size));
        return {};
    }
    size_t size = 0;
    data = file::readBinary(file_path, size);
    if (data == nullptr) {
        LOG_E(TAG, "Failed to read %s", file_path.c_str());
        return {};
    }
    return { data.get(), size };
}

BootLogo getUsbLogo(const BootScreen& screen) {
    return getSizedLogo(screen, {
        { asset_boot_logo_usb_small_png, asset_boot_logo_usb_small_png_SIZE },
        { asset_boot_logo_usb_medium_png, asset_boot_logo_usb_medium_png_SIZE },
        { asset_boot_logo_usb_large_png, asset_boot_logo_usb_large_png_SIZE }
    });
}

void setupDisplay() {
    // TODO: Support for multiple displays

    Device* display = nullptr;
    if (device_get_first_by_type(&DISPLAY_TYPE, &display) != ERROR_NONE) {
        LOG_I(TAG, "No kernel display");
        return;
    }

    // Set backlight brightness
    Device* backlight;
    if (display_get_backlight(display, &backlight) == ERROR_NONE) {
        if (!device_is_ready(backlight)) {
            if (device_start(backlight) != ERROR_NONE) {
                LOG_E(TAG, "Failed to start %s", backlight->name);
            }
        }

        settings::display::DisplaySettings settings;
        if (settings::display::load(settings)) {
        } else {
            settings = settings::display::getDefault();
        }

        // A brightness can be saved below the minimum by an older firmware
        if (settings::display::backlightSupportsBrightness(backlight)) {
            const auto min_duty = settings::display::backlightPercentToBrightness(backlight, settings::display::BACKLIGHT_MIN_PERCENT);
            settings.backlightDuty = static_cast<uint8_t>(std::max<int32_t>(settings.backlightDuty, min_duty));
        }

        if (backlight_set_brightness(backlight, settings.backlightDuty) == ERROR_NONE) {
            LOG_I(TAG, "Backlight for %s set to %d", display->name, settings.backlightDuty);
        } else {
            LOG_E(TAG, "Failed to set brightness of %s", backlight->name);
        }
        device_put(backlight);
    } else {
        LOG_I(TAG, "No backlight for %s", display->name);
    }

    device_put(display);
}

enum class UsbBootResult {
    /** Not booting into USB mass storage mode */
    None,
    Started,
    Failed
};

UsbBootResult setupUsbBootMode() {
    if (!hal::usb::isUsbBootMode()) {
        return UsbBootResult::None;
    }

    LOG_I(TAG, "Rebooting into mass storage device mode");
    auto mode = hal::usb::getUsbBootMode();  // Get mode before reset
    hal::usb::resetUsbBootMode();
    delay_millis(3000);

    bool started = false;
    if (mode == hal::usb::BootMode::Flash) {
        started = hal::usb::startMassStorageWithInternalStorage(true);
    } else if (mode == hal::usb::BootMode::Sdmmc) {
        started = hal::usb::startMassStorageWithSdmmc(true);
    }

    return started ? UsbBootResult::Started : UsbBootResult::Failed;
}

void waitForMinimalSplashDuration(TickType_t startTime) {
    const auto end_time = get_ticks();
    const auto ticks_passed = end_time - startTime;
    constexpr auto minimum_ticks = (CONFIG_TT_SPLASH_DURATION / portTICK_PERIOD_MS);
    if (minimum_ticks > ticks_passed) {
        delay_ticks(minimum_ticks - ticks_passed);
    }
}

std::string getLauncherAppId() {
    if (safe_mode_is_active()) {
        return DEFAULT_LAUNCHER_ID;
    }

    settings::BootSettings boot_properties;
    // When boot.properties hasn't been overridden, return default
    if (!settings::loadBootSettings(boot_properties)) {
        return DEFAULT_LAUNCHER_ID;
    }

    // When boot properties didn't specify an override, return default
    if (boot_properties.launcherAppId.empty()) {
        LOG_E(TAG, "Failed to load launcher configuration, or launcher not configured");
        return DEFAULT_LAUNCHER_ID;
    }

    // If the app in the boot.properties does not exist, return default
    AppManifest manifest;
    if (app_manager_find_manifest(boot_properties.launcherAppId.c_str(), &manifest) != ERROR_NONE) {
        LOG_E(TAG, "Launcher app %s not found", boot_properties.launcherAppId.c_str());
        return DEFAULT_LAUNCHER_ID;
    }

    // The boot.properties launcher app id is valid
    return boot_properties.launcherAppId;
}

void reboot() {
#ifdef ESP_PLATFORM
    esp_restart();
#else
    LOG_W(TAG, "Reboot is not supported on this platform");
#endif
}

bool isPowerOffSupported() {
    bool supported = false;
    device_for_each_of_type(&POWER_SUPPLY_TYPE, &supported, [](Device* device, void* context) {
        if (device_is_ready(device) && power_supply_supports_power_off(device)) {
            *static_cast<bool*>(context) = true;
            return false;
        }
        return true;
    });
    return supported;
}

/** @return false when no power supply could power off the system */
bool powerOff() {
    bool succeeded = false;
    device_for_each_of_type(&POWER_SUPPLY_TYPE, &succeeded, [](Device* device, void* context) {
        if (device_is_ready(device) && power_supply_supports_power_off(device) && power_supply_power_off(device) == ERROR_NONE) {
            *static_cast<bool*>(context) = true;
        }
        return true;
    });
    return succeeded;
}

/** Offers reboot and power off, or only a reboot when the device can't power off */
void showMessageAndRebootOrPowerOff(BootScreen& screen, const std::vector<std::string>& lines) {
    const bool power_off_supported = isPowerOffSupported();
    LOG_I(TAG, "Power off supported: %d", static_cast<int>(power_off_supported));
    if (!power_off_supported) {
        auto with_prompt = lines;
        with_prompt.push_back(getInputPrompt(bootTr(tr_noop("Press any key to reboot")), bootTr(tr_noop("Touch the screen to reboot"))));
        screen.show({}, with_prompt);
        waitForInput();
        reboot();
        return;
    }

    auto message = lines;
    while (waitForBootChoice(screen, {}, message) == BootChoice::PowerOff) {
        if (powerOff()) {
            // Waits for the power to go away
            while (true) {
                delay_millis(1000);
            }
        }
        LOG_E(TAG, "Power off failed");
        message = lines;
        message.push_back(bootTr(tr_noop("Power off failed.")));
    }
    reboot();
}

void waitForInputAndReboot() {
    waitForInput();
    reboot();
}

void startNextApp() {
    auto launcher_app_id = getLauncherAppId();
    uint32_t launcher_instance_id = 0;
    AppStartContext context;
    if (app_start_context_from_id(launcher_app_id.c_str(), &context) == ERROR_NONE) {
        app_start_with_context(&context, &launcher_instance_id);
    }
}

/** Input within this time after the logo shows opens the boot menu. It counts towards the minimum splash duration. */
constexpr size_t BOOT_MENU_INPUT_WINDOW_MS = 1000;

/**
 * Lets the user pick safe mode, after a crash in the code of an app or kernel module, after a boot loop,
 * or when input was seen while the logo showed.
 * @param[in] culprit the app or kernel module that crashed, or empty
 * @return true when the menu was shown
 */
bool chooseBootMode(BootScreen& screen, bool bootLoop, bool menuRequested, const std::string& culprit) {
    std::vector<std::string> lines;
    if (!culprit.empty()) {
        lines.push_back(i18n::format(bootTr(tr_noop("{} crashed")), { culprit }));
    } else if (bootLoop) {
        lines.push_back(bootTr(tr_noop("The system crashed repeatedly")));
    } else if (!menuRequested) {
        return false;
    }
    lines.push_back(bootTr(tr_noop("Select boot mode")));
    if (waitForChoice(screen, {}, lines, { bootTr(tr_noop("Normal")), bootTr(tr_noop("Safe mode")) }, 0) == 1) {
        LOG_W(TAG, "Booting in safe mode");
        safe_mode_set_active(true);
    }
    return true;
}

void notifySafeMode() {
    const char* message = tr("Radios, auto-start and app modules stay off until restart.");
    NotificationContext context = notification_context_for_app(BOOT_APP_ID, message);
    notification_context_set_title(&context, tr("Safe mode"));
    notification_context_set_severity(&context, NOTIFICATION_SEVERITY_WARNING);
    // Safe mode lasts until the restart, which also removes the notification
    notification_context_set_sticky(&context, true);
    if (notification_send(&context, nullptr) != ERROR_NONE) {
        notification_context_destroy(&context);
    }
}

#ifdef CONFIG_TT_VIBRATION_ON_BOOT
/** Short buzz when the device starts, using the strength chosen in the Vibration settings. */
void playBootVibration() {
    const auto settings = settings::vibration::loadOrGetDefault();
    if (!settings.enabled || settings.strength == 0) {
        return;
    }

    Device* device = nullptr;
    if (device_get_first_by_type(&VIBRATION_TYPE, &device) != ERROR_NONE) {
        return;
    }

    vibration_pulse(device, settings.duration_ms, static_cast<float>(settings.strength));
    device_put(device);
}
#endif

} // namespace

bool bootInit(TickType_t startTime) {
    LOG_I(TAG, "Starting boot sequence");

    bool was_panic = false;
    bool boot_loop = false;
    std::string culprit;
#ifdef ESP_PLATFORM
    // Surface the previous crash (including assert details captured by the panic handler) on the
    // serial console, since the panic output itself is usually lost with a USB CDC console.
    {
        was_panic = esp_reset_reason() == ESP_RST_PANIC;
        if (was_panic && isRtcCrashDataValid()) {
            const CrashData& crash = getRtcCrashData();
            culprit = crash.culprit;
            LOG_E(TAG, "Previous crash: cause=%d fault=0x%08x reason='%s' task='%s' culprit='%s'+0x%lx",
                  (int)crash.cause, crash.faultAddress, crash.reason, crash.taskName, crash.culprit,
                  static_cast<unsigned long>(crash.culpritOffset));
        } else {
            // Stale data from an earlier panic, or random contents from a full power cycle
            // (e.g. a power-controller shutdown).
            resetRtcCrashData();
        }
        if (was_panic) {
            boot_loop = getRtcEarlyCrashCount() >= 2;
        } else {
            resetRtcEarlyCrashCount();
        }
    }
#endif
    const bool is_usb_boot = hal::usb::isUsbBootMode();

#ifdef CONFIG_TT_VIBRATION_ON_BOOT
    if (!is_usb_boot) {
        playBootVibration();
    }
#endif

    auto start_time = get_millis();

    BootScreen screen;
    BootInputWatch input_watch;
    const bool has_screen = screen.begin();
    if (has_screen) {
        if (is_usb_boot) {
            screen.show(getUsbLogo(screen), {});
        } else {
            const auto logo_start_time = get_millis();
            auto& lvgl_logo = lvglLogo();
            const BootLogo custom_logo = was_panic ? BootLogo {} : loadCustomLogo(lvgl_logo.customData);
            if (custom_logo.data != nullptr && screen.startLogoRipple(custom_logo)) {
                lvgl_logo.logo = custom_logo;
            } else {
                lvgl_logo.customData.reset();
                lvgl_logo.logo = getLogo(screen);
                screen.startLogoRipple(lvgl_logo.logo);
            }
            const auto logo_duration = get_millis() - logo_start_time;
            if (custom_logo.data != nullptr && logo_duration > 500) {
                LOG_W(TAG, "Showing boot.png took %d ms, use a smaller image to boot faster", static_cast<int>(logo_duration));
            }
            input_watch.start();
        }
    }

    LOG_I(TAG, "Init display");
    setupDisplay();

    LOG_I(TAG, "Init timezone");
    settings::initTimeZone();

    LOG_I(TAG, "Init last known time");
    settings::initLastKnownTime();

    LOG_I(TAG, "Init NTP");
    network::ntp::init();

    // Before the services, which only start GPS time sync when a GPS device exists, and a GPS can
    // be on a Grove UART
    LOG_I(TAG, "Restore Grove modes");
    settings::grove::restoreAll();

    const bool menu_requested = input_watch.stop(BOOT_MENU_INPUT_WINDOW_MS);
#ifdef ESP_PLATFORM
    if (was_panic) {
        crashdiagnostics::showCrashScreen(screen);
        // The record has been rendered; clear it so a later normal restart doesn't report it.
        resetRtcCrashData();
    }
#endif
    // Before the services start, as they enable the radios
    if (has_screen && (chooseBootMode(screen, boot_loop, menu_requested, culprit) || was_panic) && !is_usb_boot) {
        screen.show(lvglLogo().logo, {});
    }

    LOG_I(TAG, "Init Services");
    registerAndStartServices();

    LOG_I(TAG, "Prepare file systems");
    prepareFileSystems();

    LOG_I(TAG, "Init USB host");
    hal::usbhost::systemStart();

    bool data_storage_missing = false;
    if (!paths_is_root_mounted()) {
        LOG_E(TAG, "User data storage not found");
        data_storage_missing = true;
    }

    switch (setupUsbBootMode()) {
        case UsbBootResult::None:
            break;
        case UsbBootResult::Started:
#ifdef ESP_PLATFORM
            screen.show(getUsbLogo(screen), { getInputPrompt(bootTr(tr_noop("Press any key to return to the OS")), bootTr(tr_noop("Touch the screen to return to the OS"))) });
            waitForInput();
            hal::usb::stop();
            esp_restart();
#endif
            return false;
        case UsbBootResult::Failed:
            screen.show({}, { bootTr(tr_noop("Failed to start USB mass storage:")), hal::usb::getLastError(), getInputPrompt(bootTr(tr_noop("Press any key to reboot")), bootTr(tr_noop("Touch the screen to reboot"))) });
            waitForInputAndReboot();
            return false;
    }

    registerApps();

    if (!data_storage_missing) {
        // Reads the settings of the senders here instead of when the first notification is sent from a service task
        LOG_I(TAG, "Preload notifications");
        notification_preload();
    }

    if (data_storage_missing) {
#ifdef ESP_PLATFORM
        showMessageAndRebootOrPowerOff(screen, { bootTr(tr_noop("Storage not found.")), bootTr(tr_noop("Insert SD card and reboot.")) });
#else
        char root_path[FILE_MAX_PATH_STRING_LENGTH] = "";
        paths_get_root_path(root_path, sizeof(root_path));
        showMessageAndRebootOrPowerOff(screen, { bootTr(tr_noop("Storage not found.")), i18n::format(bootTr(tr_noop("Can't access {}")), { root_path }) });
#endif
        return false;
    }

    // A script that caused a crash would otherwise run again before the crash screen and the launcher can start
    bool crashed = false;
#ifdef ESP_PLATFORM
    const auto reset_reason = esp_reset_reason();
    crashed = reset_reason == ESP_RST_PANIC || reset_reason == ESP_RST_INT_WDT || reset_reason == ESP_RST_TASK_WDT || reset_reason == ESP_RST_WDT;
#endif
    if (crashed) {
        LOG_W(TAG, "Skipping boot scripts after a crash");
    } else if (safe_mode_is_active()) {
        LOG_W(TAG, "Safe mode: skipping boot scripts");
    } else {
        runBootScripts();
    }


    LOG_I(TAG, "Loading fonts");
    lvgl::loadFonts(lvgl::loadFontConfiguration());
    lvgl::configureTheme(settings::appearance::loadOrGetDefault());

    screen.end();

    LOG_I(TAG, "Starting LVGL");
    // The panel keeps the logo until LVGL draws it again, so the screen doesn't flash
    lvgl_pause_rendering_at_start();
    lvgl::start();
    // Keeps the logo on the screen while the launcher data loads
    lvglLogo().window = window_manager_create_ext(app_scheduler_current_app_id(), createLogoWidgets, destroyLogoWidgets, nullptr);
    lvgl_lock();
    lvgl_resume_rendering();
    lvgl_unlock();
    LOG_I(TAG, "Loading launcher icons");
    loadLauncherIcons();

    size_t total_time = get_millis() - start_time;
    LOG_I(TAG, "Finished in %lu ms", static_cast<uint32_t>(total_time));

    // The logo is shown at least this long, also while LVGL shows it
    waitForMinimalSplashDuration(startTime);

    startNextApp();

    // This event will likely block as other systems are initialized
    // e.g. Wi-Fi reads AP configs from SD card
    LOG_I(TAG, "Publish event");
    system_event_emit(KERNEL_EVENT_BOOT_COMPLETED, nullptr, 0);

    // After the event, as a firmware update is only kept once the boot completed
    launcher::setBootCompleted();

    if (safe_mode_is_active()) {
        notifySafeMode();
    }

    return true;
}

void bootRemoveLogo() {
    auto& state = lvglLogo();
    if (state.window != 0) {
        window_manager_remove(state.window);
        state.window = 0;
    }
    state.customData.reset();
    state.logo = {};
}

}
