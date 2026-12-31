#include "tactility/drivers/bluetooth.h"


#include <tactility/filesystem/fs.h>
#include <Tactility/TactilityPrivate.h>
#include <Tactility/lvgl/Fonts.h>

#ifdef ESP_PLATFORM
#include <sdkconfig.h>
#endif

#include <Tactility/TactilityConfig.h>
#include <Tactility/file/File.h>
#include <Tactility/service/sound/Sound.h>
#include <Tactility/settings/RadioSettings.h>

#include <app/install.h>
#include <app/manager.h>
#include <app/manifest.h>
#include <app/start.h>

#include <tactility/device.h>
#include <tactility/drivers/display.h>
#include <tactility/drivers/grove.h>
#include <tactility/drivers/led_strip.h>
#include <tactility/drivers/power_supply.h>
#include <tactility/drivers/touch.h>
#include <tactility/drivers/trackball.h>
#include <tactility/drivers/uart_controller.h>
#include <tactility/drivers/vibration.h>
#include <tactility/filesystem/file_system.h>
#include <tactility/log.h>

#include <tactility/string/Format.hpp>

namespace tt {

constexpr auto* TAG = "Tactility";

// region Default apps

// All apps below are converted to the new app-module + window-manager model, so their manifest
// is the new, global ::AppManifest, not this namespace's old tt::app::AppManifest.
namespace app {
    namespace addgps { extern const ::AppManifest manifest; }
    namespace alertdialog { extern const ::AppManifest manifest; }
    namespace apphub { extern const ::AppManifest manifest; }
    namespace appearancesettings { extern const ::AppManifest manifest; }
    namespace automatron { extern const ::AppManifest manifest; }
    namespace fontsettings { extern const ::AppManifest manifest; }
    namespace apphubdetails { extern const ::AppManifest manifest; }
    namespace appdetails { extern const ::AppManifest manifest; }
    namespace soundsettings { extern const ::AppManifest manifest; }
    namespace boot { extern const ::AppManifest manifest; }
    namespace development { extern const ::AppManifest manifest; }
    namespace developmentprompt { extern const ::AppManifest manifest; }
    namespace display { extern const ::AppManifest manifest; }
    namespace files { extern const ::AppManifest manifest; }
    namespace fileselection { extern const ::AppManifest manifest; }
    namespace grovesettings { extern const ::AppManifest manifest; }
    namespace i2cscanner { extern const ::AppManifest manifest; }
    namespace imageviewer { extern const ::AppManifest manifest; }
    namespace inputdialog { extern const ::AppManifest manifest; }
    namespace launcher { extern const ::AppManifest manifest; }
    namespace ledstripsettings { extern const ::AppManifest manifest; }
    namespace locationsettings { extern const ::AppManifest manifest; }
    namespace notes { extern const ::AppManifest manifest; }
    namespace power { extern const ::AppManifest manifest; }
    namespace shutdown { extern const ::AppManifest manifest; }
    namespace qrcode { extern const ::AppManifest manifest; }
    namespace selectiondialog { extern const ::AppManifest manifest; }
    namespace settingsapp { extern const ::AppManifest manifest; }
    namespace setup { extern const ::AppManifest manifest; }
    namespace shell { extern const ::AppManifest manifest; extern const ::AppManifest sh_manifest; }
    namespace systeminfo { extern const ::AppManifest manifest; }
    namespace terminal { extern const ::AppManifest manifest; }
    namespace terminalsettings { extern const ::AppManifest manifest; }
    namespace languagesettings { extern const ::AppManifest manifest; }
    namespace timedatesettings { extern const ::AppManifest manifest; }
    namespace meshchat {
        extern const ::AppManifest manifest;
        extern const ::AppManifest conversationManifest;
        extern const ::AppManifest addContactManifest;
        extern const ::AppManifest infoManifest;
        extern const ::AppManifest contactDetailsManifest;
    }
    namespace meshsettings { extern const ::AppManifest manifest; }
    namespace notificationsettings { extern const ::AppManifest manifest; }
    namespace softwaresettings { extern const ::AppManifest manifest; }
    namespace standbysettings { extern const ::AppManifest manifest; }
#ifdef CONFIG_TT_TOUCH_CALIBRATION_SUPPORTED
    namespace touchcalibration { extern const ::AppManifest manifest; }
#endif
    namespace timezone { extern const ::AppManifest manifest; }
    namespace usbsettings { extern const ::AppManifest manifest; }
    namespace vibrationsettings { extern const ::AppManifest manifest; }
    namespace kernelsettings { extern const ::AppManifest manifest; }
    namespace btmanage { extern const ::AppManifest manifest; }
    namespace btpeersettings { extern const ::AppManifest manifest; }
    namespace wifiapsettings { extern const ::AppManifest manifest; }
    namespace wificonnect { extern const ::AppManifest manifest; }
    namespace wifimanage { extern const ::AppManifest manifest; }

    namespace keyboardsettings { extern const ::AppManifest manifest; }

    namespace trackballsettings { extern const ::AppManifest manifest; } // T-Deck only for now

#if TT_FEATURE_SCREENSHOT_ENABLED
    namespace screenshot { extern const ::AppManifest manifest; }
#endif
}

// endregion

static void setFileExtensions(const char* appId, const char* extensions) {
    if (app_manager_set_file_extensions(appId, extensions) != ERROR_NONE) {
        LOG_E(TAG, "Failed to register the extensions of %s", appId);
    }
}

/** The apps that open files of other apps, such as the Files app, find them by these extensions */
static void registerFileExtensions() {
    setFileExtensions(app::imageviewer::manifest.id, "png,jpg,jpeg,svg");
    setFileExtensions(app::terminal::manifest.id, "sh");
    setFileExtensions(app::notes::manifest.id,
        "txt,md,rst,adoc,csv,tsv,log,diff,patch,"
        "bash,awk,sed,tcl,"
        "c,h,"
        "py,lua,js,"
        "yaml,yml,json,json5,toml,"
        "ini,cfg,conf,config,properties,env,"
        "gitignore,gitattributes,"
        "html,htm,css,scss,sass,less,xml,svg,"
        "codepoints"
    );
}

// List of all apps excluding Boot app (as Boot app calls this function indirectly)
static void registerInternalApps() {
    LOG_I(TAG, "Registering internal apps");

    app_manager_add(&app::alertdialog::manifest);
    app_manager_add(&app::apphub::manifest);
    app_manager_add(&app::apphubdetails::manifest);
    app_manager_add(&app::appdetails::manifest);
    if (service::sound::isAvailable()) {
        app_manager_add(&app::soundsettings::manifest);
    }
    if (device_exists_of_type(&DISPLAY_TYPE)) {
        app_manager_add(&app::appearancesettings::manifest);
        if (lvgl::isFontChangeSupported()) {
            app_manager_add(&app::fontsettings::manifest);
        }
        app_manager_add(&app::display::manifest);
    }
    if (device_exists_of_type(&LED_STRIP_TYPE)) {
        app_manager_add(&app::ledstripsettings::manifest);
    }
    app_manager_add(&app::files::manifest);
    app_manager_add(&app::fileselection::manifest);
    app_manager_add(&app::i2cscanner::manifest);
    app_manager_add(&app::imageviewer::manifest);
    app_manager_add(&app::inputdialog::manifest);
    app_manager_add(&app::launcher::manifest);
    app_manager_add(&app::locationsettings::manifest);
    app_manager_add(&app::notes::manifest);
    app_manager_add(&app::shutdown::manifest);
    if (device_exists_of_type(&VIBRATION_TYPE)) {
        app_manager_add(&app::vibrationsettings::manifest);
    }
    app_manager_add(&app::qrcode::manifest);
    app_manager_add(&app::selectiondialog::manifest);
    app_manager_add(&app::setup::manifest);
    app_manager_add(&app::shell::manifest);
    app_manager_add(&app::shell::sh_manifest);
    app_manager_add(&app::systeminfo::manifest);
#ifdef CONFIG_TT_LANGUAGE_SELECTION
    app_manager_add(&app::languagesettings::manifest);
#endif
    app_manager_add(&app::timedatesettings::manifest);
    app_manager_add(&app::terminal::manifest);
    app_manager_add(&app::terminalsettings::manifest);
#ifdef CONFIG_TT_TOUCH_CALIBRATION_SUPPORTED
    app_manager_add(&app::touchcalibration::manifest);
#endif
    app_manager_add(&app::timezone::manifest);
    app_manager_add(&app::wifiapsettings::manifest);
    app_manager_add(&app::wificonnect::manifest);
    app_manager_add(&app::wifimanage::manifest);

    app_manager_add(&app::development::manifest);
    app_manager_add(&app::developmentprompt::manifest);
    // Keyboard settings: the "Mobile keyboard" option (long-press for alternate characters) needs
    // a pointer to be usable, and the backlight controls need a keyboard backlight device that
    // actually started. A board with neither would get an empty Keyboard app, so don't register it.
    Device* backlight_probe = nullptr;
    bool has_keyboard_backlight = false;
    if (device_get_by_name("keyboard_backlight", &backlight_probe) == ERROR_NONE) {
        has_keyboard_backlight = device_is_ready(backlight_probe);
        device_put(backlight_probe);
    }
    if (device_exists_of_type(&TOUCH_TYPE) || has_keyboard_backlight) {
        app_manager_add(&app::keyboardsettings::manifest);
    }

    if (device_exists_of_type(&TRACKBALL_TYPE)) {
        app_manager_add(&app::trackballsettings::manifest);
    }

    if (settings::radio::hasRadio()) {
        app_manager_add(&app::meshchat::manifest);
        app_manager_add(&app::meshchat::conversationManifest);
        app_manager_add(&app::meshchat::addContactManifest);
        app_manager_add(&app::meshchat::infoManifest);
        app_manager_add(&app::meshchat::contactDetailsManifest);
        app_manager_add(&app::meshsettings::manifest);
    }

    // Notifications also come from apps and services on devices without a radio
    app_manager_add(&app::notificationsettings::manifest);
    app_manager_add(&app::settingsapp::manifest);
    app_manager_add(&app::softwaresettings::manifest);
    app_manager_add(&app::standbysettings::manifest);

#if defined(CONFIG_TINYUSB_MSC_ENABLED) && CONFIG_TINYUSB_MSC_ENABLED
    app_manager_add(&app::usbsettings::manifest);
#endif

    app_manager_add(&app::kernelsettings::manifest);

#if TT_FEATURE_SCREENSHOT_ENABLED
    app_manager_add(&app::screenshot::manifest);
#endif

#if TT_FEATURE_AUTOMATRON_ENABLED
    app_manager_add(&app::automatron::manifest);
#endif

    if (device_exists_of_type(&GROVE_TYPE)) {
        app_manager_add(&app::grovesettings::manifest);
    }

    auto enable_gps =
#if defined(__linux__) || defined(__APPLE__)
    true;
#else
    device_exists_of_type(&UART_CONTROLLER_TYPE) || device_exists_of_type(&GROVE_TYPE);
#endif

    if (enable_gps) {
        app_manager_add(&app::addgps::manifest);
    }

    if (device_exists_of_type(&POWER_SUPPLY_TYPE)) {
        app_manager_add(&app::power::manifest);
    }

    if (device_exists_of_type(&BLUETOOTH_TYPE)) {
        app_manager_add(&app::btmanage::manifest);
        app_manager_add(&app::btpeersettings::manifest);
    }

    registerFileExtensions();
}

// Registers every mounted filesystem's app install directory with app-module (see
// app_manager_install_path_add()/app_manager_install_path_scan() in app/install.h), then scans
// them once to register whatever's already installed there.
static void registerInstalledAppsFromFileSystems() {
    file_system_for_each(nullptr, [](auto* fs, void* context) {
        if (!file_system_is_mounted(fs)) return true;
        char path[128];
        if (file_system_get_path(fs, path, sizeof(path)) != ERROR_NONE) return true;
        const auto app_path = tt::string::format("%s/tactility/app", path);
        if (directory_exists(app_path.c_str())) {
            LOG_I(TAG, "Registering install path %s", app_path.c_str());
            app_manager_install_path_add(app_path.c_str());
        }
        return true;
    });
    app_manager_install_path_scan();
}

void registerApps() {
    registerInternalApps();
    registerInstalledAppsFromFileSystems();
}

void startBootApp() {
    LOG_I(TAG, "Starting boot app");
    // The boot app takes care of registering system apps, user services and user apps, and starts LVGL.
    app_manager_add(&app::boot::manifest);
    uint32_t boot_instance_id = 0;
    AppStartContext boot_context = app_start_context_for_manifest(&app::boot::manifest);
    app_start_with_context(&boot_context, &boot_instance_id);
}

} // namespace
