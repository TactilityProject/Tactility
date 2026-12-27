#include <Tactility/TactilityPrivate.h>

#ifdef ESP_PLATFORM
#include <sdkconfig.h>
#include <app_esp32/module.h>
#endif

#if __has_include(<unistd.h>) && not defined(ESP_PLATFORM)
#define TT_IS_POSIX 1
#else
#define TT_IS_POSIX 0
#endif

#if TT_IS_POSIX or defined(ESP_PLATFORM) // esp-idf supports certain posix symbols
#include <posix_symbols/module.h>
#endif

#if TT_IS_POSIX
#include <app_posix/module.h>
#endif

#include <app/module.h>
#include <app_hub/module.h>
#ifdef TT_AUDIO_MODULES_ENABLED
#include <audio_decoder/module.h>
#endif
#include <binfont/module.h>
#include <bluetooth/module.h>
#include <c_symbols/module.h>
#include <coreutils/module.h>
#include <cpp_symbols/module.h>
#include <development/module.h>
#include <development/remote_access.h>
#include <crypt/module.h>
#include <freertos/module.h>
#include <gps/module.h>
#include <gps_uart/module.h>
#include <graphics/module.h>
#include <http/module.h>
#include <jpeg/module.h>
#include <json_stream_module/module.h>
#include <lodepng/module.h>
#include <miniz_module/module.h>
#include <nanopb_module/module.h>
#include <nfc/module.h>
#include <localisation/module.h>
#include <location/module.h>
#include <lvgl/module.h>
#include <lvgl_window_manager/module.h>
#include <mbedtls/module.h>
#include <mesh/module.h>
#include <mesh_meshcore/module.h>
#include <mesh_meshtastic/module.h>
#include <notification/module.h>
#include <pthread/module.h>
#include <service/module.h>
#include <sound/module.h>
#include <wifi/module.h>

#include <tactility/check.h>
#include <tactility/error.h>
#include <tactility/log.h>
#include <tactility/module.h>

namespace tt {

constexpr auto* TAG = "InitModules";

/**
 * The modules that initModules() starts, in this order.
 * The following groups of symbols are sorted by the estimated chance of them occurring.
 */
static Module* const BASE_MODULES[] = {
    // C/C++/Posix symbols
    &c_symbols_module,
#if TT_IS_POSIX or defined(ESP_PLATFORM) // esp-idf supports certain posix symbols
    &posix_symbols_module,
#endif
    &cpp_symbols_module,
    // OS level symbols
    &freertos_module,
    &pthread_module,
    // Other libraries
    &http_module,
    &json_stream_module,
    &localisation_module,
    &graphics_module,
    &jpeg_module,
    &lodepng_module,
    &miniz_module,
    &nanopb_module,
    &binfont_module,
    &service_module,
    &app_module,
    &notification_module,
    &coreutils_module,
    &crypt_module,
#ifdef TT_AUDIO_MODULES_ENABLED
    &audio_decoder_module,
#endif
    &mbedtls_module,
    &gps_module,
    &gps_uart_module,
    &nfc_module,
#ifdef ESP_PLATFORM
    &app_esp32_module,
#elif TT_IS_POSIX
    &app_posix_module,
#endif
};

/** The modules that start with the services and the UI */
static Module* const LATER_MODULES[] = {
    &sound_module,
    &bluetooth_module,
    &wifi_module,
    &location_module,
    &app_hub_module,
    &mesh_module,
    &mesh_meshcore_module,
    &mesh_meshtastic_module,
    &development_module,
    &lvgl_module,
    &lvgl_window_manager_module
};

static void checkResult(const Module* module, error_t result) {
    if (result != ERROR_NONE) {
        LOG_E(TAG, "Module %s failed: %s", module->name, error_to_string(result));
        check(false);
    }
}

void initModules() {
    // Before the first display call, so that remote sessions know the state of the display
    development_remote_start();

    // The symbols of all modules can be used from here on, e.g. by modules of packages, which load before LVGL starts
    for (auto* module : BASE_MODULES) {
        checkResult(module, module_ensure_added(module));
    }
    for (auto* module : LATER_MODULES) {
        checkResult(module, module_ensure_added(module));
    }

    // LATER_MODULES start once what they depend on is ready, such as their configuration, settings and other services:
    // - The modules of services in registerAndStartServices()
    // - lvgl_module in lvgl::start(), and lvgl_window_manager_module each time that LVGL has started
    for (auto* module : BASE_MODULES) {
        checkResult(module, module_ensure_started(module));
    }
}

} // namespace
