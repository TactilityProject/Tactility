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
#ifdef TT_AUDIO_MODULES_ENABLED
#include <audio_decoder/module.h>
#endif
#include <binfont/module.h>
#include <c_symbols/module.h>
#include <coreutils/module.h>
#include <cpp_symbols/module.h>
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
#include <localisation/module.h>
#include <mbedtls/module.h>
#include <notification/module.h>
#include <pthread/module.h>

#include <tactility/check.h>
#include <tactility/module.h>


namespace tt {

void initModules() {
    // Before the first display call, so that remote sessions know the state of the display
    development_remote_start();
    // The following groups of symbols are sorted by the estimated chance of them occurring

    // C/C++/Posix symbols
    check(module_ensure_started(&c_symbols_module) == ERROR_NONE);
#if TT_IS_POSIX or defined(ESP_PLATFORM) // esp-idf supports certain posix symbols
    check(module_ensure_started(&posix_symbols_module) == ERROR_NONE);
#endif
    check(module_ensure_started(&cpp_symbols_module) == ERROR_NONE);
    // OS level symbols
    check(module_ensure_started(&freertos_module) == ERROR_NONE);
    check(module_ensure_started(&pthread_module) == ERROR_NONE);
    // Other libraries
    check(module_ensure_started(&http_module) == ERROR_NONE);
    check(module_ensure_started(&json_stream_module) == ERROR_NONE);
    check(module_ensure_started(&localisation_module) == ERROR_NONE);
    check(module_ensure_started(&graphics_module) == ERROR_NONE);
    check(module_ensure_started(&jpeg_module) == ERROR_NONE);
    check(module_ensure_started(&lodepng_module) == ERROR_NONE);
    check(module_ensure_started(&miniz_module) == ERROR_NONE);
    check(module_ensure_started(&nanopb_module) == ERROR_NONE);
    check(module_ensure_started(&binfont_module) == ERROR_NONE);
    check(module_ensure_started(&app_module) == ERROR_NONE);
    check(module_ensure_started(&notification_module) == ERROR_NONE);
    check(module_ensure_started(&coreutils_module) == ERROR_NONE);
    check(module_ensure_started(&crypt_module) == ERROR_NONE);
#ifdef TT_AUDIO_MODULES_ENABLED
    check(module_ensure_started(&audio_decoder_module) == ERROR_NONE);
#endif
    check(module_ensure_started(&mbedtls_module) == ERROR_NONE);
    check(module_ensure_started(&gps_module) == ERROR_NONE);
    check(module_ensure_started(&gps_uart_module) == ERROR_NONE);
#ifdef ESP_PLATFORM
    check(module_ensure_started(&app_esp32_module) == ERROR_NONE);
#elif TT_IS_POSIX
    check(module_ensure_started(&app_posix_module) == ERROR_NONE);
#endif
}

} // namespace
